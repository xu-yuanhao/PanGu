/* Pi d5b3de22 system-one-shared.ts, openai-decisions.ts and openrouter-images.ts. */
#include "inference-internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>

typedef yyjson_mut_doc doc;
typedef yyjson_mut_val val;
typedef yyjson_val json;
#define GET yyjson_obj_get
#define STR yyjson_mut_obj_add_str
#define OBJ yyjson_mut_obj_add_obj
#define ARR yyjson_mut_obj_add_arr
#define ITEM yyjson_mut_arr_add_obj
#define TYPE(v,t) yyjson_equals_str(GET(v,"type"),t)
static int copy(doc *d,val *o,const char *key,json *v) {
  return v && yyjson_mut_obj_add_val(d,o,key,yyjson_val_mut_copy(d,v));
}
static int named(doc *d,val *o,json *name,val *v) {
  return v && yyjson_mut_obj_put(o,yyjson_val_mut_copy(d,name),v);
}
static int append(buffer *b,json *s) {
  return yyjson_is_str(s) && pg_chat_append(b,yyjson_get_str(s),yyjson_get_len(s));
}
static val *url(doc *d,json *image) {
  buffer b={0};
  int ok=pg_chat_append(&b,"data:",5) && append(&b,GET(image,"mimeType")) &&
         pg_chat_append(&b,";base64,",8) && append(&b,GET(image,"data"));
  val *v=ok ? yyjson_mut_strncpy(d,b.data,b.len) : NULL;
  free(b.data);
  return v;
}
static int image_url(doc *d,val *parts,json *image) {
  val *item=ITEM(d,parts);
  return STR(d,item,"type","image_url") &&
      yyjson_mut_obj_add_val(d,OBJ(d,item,"image_url"),"url",url(d,image));
}
static int has(json *arr,const char *v) {
  size_t i,n;
  json *item;
  yyjson_arr_foreach(arr,i,n,item) if (yyjson_equals_str(item,v)) return 1;
  return 0;
}
static int image_request(doc *d,val *root,json *ctx,json *meta) {
  val *msg=ITEM(d,ARR(d,root,"messages")),*parts=ARR(d,msg,"content"),*modalities=ARR(d,root,"modalities");
  json *input=GET(ctx,"input"),*item;
  if (!parts || !modalities || !yyjson_is_arr(input) || !STR(d,msg,"role","user") ||
      !yyjson_mut_obj_add_bool(d,root,"stream",0) || !yyjson_mut_arr_add_str(d,modalities,"image") ||
      (has(GET(meta,"output"),"text") && !yyjson_mut_arr_add_str(d,modalities,"text"))) return 0;
  size_t i,n;
  yyjson_arr_foreach(input,i,n,item) {
    if (TYPE(item,"text")) {
      val *p=ITEM(d,parts);
      if (!STR(d,p,"type","text") || !yyjson_is_str(GET(item,"text")) || !copy(d,p,"text",GET(item,"text"))) return 0;
    } else if (!TYPE(item,"image") || !image_url(d,parts,item)) return 0;
  }
  return 1;
}
static int decision_question(doc *d,val *arr,json *id,json *q) {
  val *item=ITEM(d,arr);
  json *criteria=GET(q,"criteria"),*instructions=GET(q,"instructions"),*k,*v;
  if (!item || !copy(d,item,"name",id) || !yyjson_is_str(instructions)) return 0;
  if (TYPE(q,"bool")) {
    buffer b={0};
    int ok=STR(d,item,"type","predicate") && append(&b,instructions);
    const char *keys[]={"true","false"},*labels[]={"True means: ","False means: "};
    int first=1;
    for (size_t i=0; ok && i<2; ++i) {
      v=GET(criteria,keys[i]);
      if (!yyjson_is_str(v) || !yyjson_get_len(v)) continue;
      ok=pg_chat_append(&b,"\n\n",first ? 2 : 1) && pg_chat_append(&b,labels[i],strlen(labels[i])) && append(&b,v);
      first=0;
    }
    ok=ok && yyjson_mut_obj_add_strncpy(d,item,"instructions",b.data,b.len);
    free(b.data);
    return ok;
  }
  if (!copy(d,item,"instructions",instructions) || !copy(d,item,"type",GET(q,"type"))) return 0;
  size_t i,n;
  if (TYPE(q,"choice") && yyjson_is_obj(criteria)) {
    val *choices=ARR(d,item,"choices");
    if (!choices) return 0;
    yyjson_obj_foreach(criteria,i,n,k,v) {
      val *choice=ITEM(d,choices);
      if (!copy(d,choice,"value",k) || (yyjson_get_len(v) && !copy(d,choice,"description",v))) return 0;
    }
    return 1;
  }
  if (!TYPE(q,"score") || !yyjson_is_arr(criteria)) return 0;
  val *levels=ARR(d,item,"levels");
  if (!levels) return 0;
  yyjson_arr_foreach(criteria,i,n,v) if (!copy(d,ITEM(d,levels),"label",v)) return 0;
  return 1;
}
static int decision_input(doc *d,val *root,json *state,json *images) {
  if (yyjson_arr_size(images)>128) return 0;
  size_t len=0;
  char *raw=yyjson_val_write(state,0,&len);
  if (!raw) return 0;
  val *text=yyjson_mut_strncpy(d,raw,len);
  free(raw);
  if (!yyjson_arr_size(images)) return yyjson_mut_obj_add_val(d,root,"input",text);
  val *user=ITEM(d,ARR(d,root,"input")),*parts=ARR(d,user,"content"),*p=ITEM(d,parts);
  if (!STR(d,user,"role","user") || !STR(d,p,"type","input_text") || !yyjson_mut_obj_add_val(d,p,"text",text)) return 0;
  size_t i,n;
  json *image;
  yyjson_arr_foreach(images,i,n,image) {
    p=ITEM(d,parts);
    if (!STR(d,p,"type","input_image") || !yyjson_mut_obj_add_val(d,p,"image_url",url(d,image))) return 0;
  }
  return 1;
}
static int system_input(doc *d,val *root,json *state,json *images,json *meta,int *opt_in) {
  if (!yyjson_arr_size(images)) return copy(d,root,"state",state);
  if (!has(GET(meta,"input"),"image")) return 0;
  json *compat=GET(meta,"compat"),*format=GET(compat,"imageInput");
  *opt_in=yyjson_is_true(GET(compat,"sendImageOptInHeader"));
  int urls=yyjson_equals_str(format,"state-image-urls"),clef=yyjson_equals_str(format,"images");
  if (clef && yyjson_arr_size(images)>4) return 0;
  val *parts=ARR(d,root,clef ? "images" : "state");
  val *assets=!urls && !clef ? OBJ(d,root,"assets") : NULL;
  if (!parts) return 0;
  size_t i,n;
  json *image;
  yyjson_arr_foreach(images,i,n,image) {
    json *mime=GET(image,"mimeType");
    int png=yyjson_equals_str(mime,"image/png"),jpeg=yyjson_equals_str(mime,"image/jpeg");
    if (urls) {
      if (!image_url(d,parts,image)) return 0;
    } else if (clef) {
      if ((!png && !jpeg && !yyjson_equals_str(mime,"image/webp")) || !yyjson_mut_arr_append(parts,url(d,image))) return 0;
    } else {
      char tag[48];
      snprintf(tag,sizeof(tag),"<image-%zu>",i+1);
      val *asset=yyjson_mut_obj(d);
      if ((!png && !jpeg) || !yyjson_is_str(GET(image,"data")) ||
          !yyjson_mut_obj_add(assets,yyjson_mut_strcpy(d,tag),asset) || !yyjson_mut_arr_add_strcpy(d,parts,tag) ||
          !STR(d,asset,"type","image") || !STR(d,asset,"format",png ? "png" : "jpeg") ||
          !copy(d,asset,"data_base64",GET(image,"data"))) return 0;
    }
  }
  return clef ? copy(d,root,"state",state) : yyjson_mut_arr_append(parts,yyjson_val_mut_copy(d,state));
}
static int classifier_request(doc *d,val *root,json *ctx,json *meta,int decisions,int cloud,int *opt_in) {
  json *state=GET(ctx,"state"),*images=GET(ctx,"images"),*questions=GET(ctx,"questions");
  if (!state || !yyjson_is_obj(questions) || (images && !yyjson_is_arr(images))) return 0;
  val *body=cloud ? OBJ(d,root,"input") : root;
  val *target=decisions ? ARR(d,body,"questions") : OBJ(d,body,"questions");
  if (!target) return 0;
  size_t i,n;
  json *k,*q;
  yyjson_obj_foreach(questions,i,n,k,q) {
    if (!TYPE(q,"choice") && !TYPE(q,"score") && !TYPE(q,"bool")) return 0;
    if (decisions) {
      if (!decision_question(d,target,k,q)) return 0;
    } else {
      val *question=yyjson_val_mut_copy(d,q);
      if (!named(d,target,k,question)) return 0;
      if (TYPE(q,"bool") && !yyjson_mut_obj_put(question,yyjson_mut_str(d,"type"),yyjson_mut_str(d,"noul"))) return 0;
    }
  }
  return decisions ? decision_input(d,body,state,images) : system_input(d,body,state,images,meta,opt_in);
}

static int usage(doc *d,val *result,json *v,json *meta,int image) {
  if (!yyjson_is_obj(v) || (!image && !GET(v,"input_tokens") && !GET(v,"output_tokens"))) return 1;
  json *detail=GET(v,"prompt_tokens_details");
  pangu_usage u={0};
  u.input=yyjson_get_uint(GET(v,image ? "prompt_tokens" : "input_tokens"));
  u.output=yyjson_get_uint(GET(v,image ? "completion_tokens" : "output_tokens"));
  if (image) {
    uint64_t cached=yyjson_get_uint(GET(detail,"cached_tokens"));
    u.cache_write=yyjson_get_uint(GET(detail,"cache_write_tokens"));
    u.cache_read=cached>u.cache_write ? cached-u.cache_write : 0;
    uint64_t used=u.cache_read+u.cache_write;
    u.input=u.input>used ? u.input-used : 0;
  }
  pg_usage_cost(&u,GET(meta,"cost"),1);
  val *tokens=OBJ(d,result,"usage"),*cost=OBJ(d,tokens,"cost");
  return cost && yyjson_mut_obj_add_uint(d,tokens,"input",u.input) &&
      yyjson_mut_obj_add_uint(d,tokens,"output",u.output) &&
      yyjson_mut_obj_add_uint(d,tokens,"cacheRead",u.cache_read) &&
      yyjson_mut_obj_add_uint(d,tokens,"cacheWrite",u.cache_write) &&
      yyjson_mut_obj_add_uint(d,tokens,"totalTokens",u.input+u.output+u.cache_read+u.cache_write) &&
      yyjson_mut_obj_add_real(d,cost,"input",u.input_cost) &&
      yyjson_mut_obj_add_real(d,cost,"output",u.output_cost) &&
      yyjson_mut_obj_add_real(d,cost,"cacheRead",u.cache_read_cost) &&
      yyjson_mut_obj_add_real(d,cost,"cacheWrite",u.cache_write_cost) &&
      yyjson_mut_obj_add_real(d,cost,"total",u.total_cost) &&
      (!image || yyjson_mut_obj_add_bool(d,cost,"totalFromProvider",0));
}
static int images_output(doc *d,val *result,val *output,json *body) {
  if (GET(body,"id") && !copy(d,result,"responseId",GET(body,"id"))) return 0;
  json *msg=GET(yyjson_arr_get_first(GET(body,"choices")),"message"),*text=GET(msg,"content");
  if (yyjson_is_str(text) && yyjson_get_len(text)) {
    val *p=ITEM(d,output);
    if (!STR(d,p,"type","text") || !copy(d,p,"text",text)) return 0;
  }
  size_t i,n;
  json *image;
  yyjson_arr_foreach(GET(msg,"images"),i,n,image) {
    json *v=GET(image,"image_url");
    if (yyjson_is_obj(v)) v=GET(v,"url");
    const char *src=yyjson_get_str(v);
    if (!src || strncmp(src,"data:",5)) continue;
    const char *sep=strchr(src+5,';');
    if (!sep || sep==src+5 || strncmp(sep,";base64,",8) || !sep[8]) continue;
    val *p=ITEM(d,output);
    if (!STR(d,p,"type","image") || !yyjson_mut_obj_add_strncpy(d,p,"mimeType",src+5,(size_t)(sep-src-5)) ||
        !yyjson_mut_obj_add_strcpy(d,p,"data",sep+8)) return 0;
  }
  return yyjson_is_arr(GET(body,"choices"));
}
static int number(doc *d,val *o,const char *key,json *v) {
  return yyjson_is_num(v) && copy(d,o,key,v);
}
static int answer(doc *d,val *out,json *q,json *a,int decisions) {
  if (!out || !a || !copy(d,out,"type",GET(q,"type"))) return 0;
  if (TYPE(q,"bool"))
    return TYPE(a,decisions ? "predicate" : "noul") &&
           number(d,out,"probability",GET(a,decisions ? "probability" : "noul"));
  if (!number(d,out,"confidence",GET(a,"confidence"))) return 0;
  if (TYPE(q,"score")) return TYPE(a,"score") && number(d,out,"score",GET(a,"score"));
  if (!TYPE(a,"choice") || !yyjson_is_str(GET(a,"choice")) || !copy(d,out,"choice",GET(a,"choice"))) return 0;
  json *probs=GET(a,"probabilities"),*k,*v;
  val *map=OBJ(d,out,"probabilities");
  if (!map) return 0;
  size_t i,n;
  if (decisions) {
    if (!yyjson_is_arr(probs)) return 0;
    yyjson_arr_foreach(probs,i,n,v) {
      k=GET(v,"value");
      json *prob=GET(v,"probability");
      if (!yyjson_is_str(k) || !yyjson_is_num(prob) || !named(d,map,k,yyjson_val_mut_copy(d,prob))) return 0;
    }
  } else {
    if (!yyjson_is_obj(probs)) return 0;
    yyjson_obj_foreach(probs,i,n,k,v)
      if (!yyjson_is_num(v) || !named(d,map,k,yyjson_val_mut_copy(d,v))) return 0;
  }
  return 1;
}
static int answers(doc *d,val *out,json *questions,json *values,int decisions) {
  if (decisions ? !yyjson_is_arr(values) : !yyjson_is_obj(values)) return 0;
  size_t i,n,j,m;
  json *k,*q,*entry;
  yyjson_obj_foreach(questions,i,n,k,q) {
    json *a=NULL;
    if (decisions) {
      yyjson_arr_foreach(values,j,m,entry)
        if (yyjson_equals_strn(GET(entry,"name"),yyjson_get_str(k),yyjson_get_len(k))) a=entry;
    } else a=yyjson_obj_getn(values,yyjson_get_str(k),yyjson_get_len(k));
    val *v=yyjson_mut_obj(d);
    if (!answer(d,v,q,a,decisions) || !named(d,out,k,v)) return 0;
  }
  return 1;
}
pangu_status pg_inference_execute(const pg_inference_entry *entry,const pg_inference_request *q,
    buffer *base,pangu_slice key,const pg_provider_headers *headers,long timeout,pangu_slice *out) {
  int image=q->kind==PG_IMAGE_GENERATION,decisions=!strcmp(entry->model.api.data,"openai-decisions");
  int cloud=!strcmp(entry->model.api.data,"cloudflare-workers-ai-system-one"),opt_in=0;
  const char *path=image ? "/chat/completions" : decisions ? "/decisions" : cloud ? "/run" : "/systemone";
  if (!pg_chat_append(base,path,strlen(path))) return PANGU_NOMEM;
  pangu_slice metadata=entry->model.metadata_json;
  yyjson_doc *model=yyjson_read(metadata.data,metadata.len,0),*context=yyjson_read(q->context_json.data,q->context_json.len,0);
  yyjson_doc *options=q->options_json.len ? yyjson_read(q->options_json.data,q->options_json.len,0) : NULL;
  json *meta=yyjson_doc_get_root(model),*ctx=yyjson_doc_get_root(context),*opts=yyjson_doc_get_root(options);
  doc *d=yyjson_mut_doc_new(NULL);
  val *root=yyjson_mut_obj(d),*result=yyjson_mut_obj(d);
  yyjson_doc *response=NULL;
  char *wire=NULL;
  size_t len=0;
  long code=0,timed_out=0;
  char timeout_message[96];
  pangu_status st=PANGU_NOMEM;
  uv_timeval64_t now={0};
  if (!model || !root || !result || uv_gettimeofday(&now) ||
      !copy(d,result,"model",GET(meta,"id")) || !copy(d,result,"api",GET(meta,"api")) ||
      !copy(d,result,"provider",GET(meta,"provider")) ||
      !yyjson_mut_obj_add_sint(d,result,"timestamp",now.tv_sec*1000+now.tv_usec/1000)) goto done;
  if (!yyjson_is_obj(ctx) || (q->options_json.len && !yyjson_is_obj(opts)) ||
      (key.len && (memchr(key.data,0,key.len) || memchr(key.data,'\r',key.len) || memchr(key.data,'\n',key.len)))) {
    st=PANGU_INVALID; goto done;
  }
  const char *error="Invalid model input";
  if (!copy(d,root,"model",GET(meta,"id"))) goto done;
  if (!(image ? image_request(d,root,ctx,meta) : classifier_request(d,root,ctx,meta,decisions,cloud,&opt_in))) {
    st=PANGU_MODEL_ERROR; goto finish;
  }
  if (!key.len) { st=PANGU_MODEL_ERROR; error="Missing API key"; goto finish; }
  yyjson_mut_doc_set_root(d,root);
  wire=yyjson_mut_write(d,0,&len);
  if (!wire) goto done;
  pangu_slice body={wire,len},replacement={0};
  error="Request callback failed";
  if (q->poll && (st=q->poll(q->ctx))) goto finish;
  if (q->payload && (st=q->payload(q->ctx,body,&replacement))) goto finish;
  if (replacement.len) {
    yyjson_doc *v=yyjson_read(replacement.data,replacement.len,0);
    int valid=yyjson_is_obj(yyjson_doc_get_root(v));
    yyjson_doc_free(v);
    if (!valid) { st=PANGU_INVALID; goto done; }
    body=replacement;
  }
  st=pg_inference_post(q,base->data,key,body,opts,headers,timeout,opt_in,decisions,&response,&code,&timed_out);
  error=decisions && code==504 ? "OpenAI Decisions gateway timeout (504)" : "Provider request failed";
  if (st==PANGU_MODEL_ERROR && code>=400 && !(decisions && code==504)) {
    snprintf(timeout_message,sizeof(timeout_message),"Provider request failed (HTTP %ld)",code);
    error=timeout_message;
  } else if (st==PANGU_MODEL_ERROR && code>=200 && code<300 && !response) {
    error="Invalid provider JSON response";
  }
  if (timed_out) {
    snprintf(timeout_message,sizeof(timeout_message),"Request timed out after %ldms",timed_out);
    error=timeout_message;
  }
finish:
  {
    json *v=yyjson_doc_get_root(response);
    val *output=image ? yyjson_mut_arr(d) : yyjson_mut_obj(d);
    if (!st && cloud) {
      v=yyjson_is_false(GET(v,"success")) ? NULL : GET(v,"result");
      if (!GET(v,"answers")) v=yyjson_equals_str(GET(v,"state"),"Completed") ? GET(v,"result") : NULL;
      if (!v) { st=PANGU_MODEL_ERROR; error="Workers AI run did not complete"; }
    }
    if (!st && !usage(d,result,GET(v,"usage"),meta,image)) { st=PANGU_NOMEM; goto done; }
    if (!st && !(image ? images_output(d,result,output,v) :
                 answers(d,output,GET(ctx,"questions"),GET(v,"answers"),decisions))) {
      st=PANGU_MODEL_ERROR;
      error="Missing, refused or invalid model output";
      output=image ? yyjson_mut_arr(d) : yyjson_mut_obj(d);
    }
    if (!output || !yyjson_mut_obj_add_val(d,result,image ? "output" : "answers",output) ||
        !STR(d,result,"stopReason",!st ? "stop" : st==PANGU_CANCELLED ? "aborted" : "error") ||
        (st && !STR(d,result,"errorMessage",st==PANGU_CANCELLED ? "Request aborted" : error)) ||
        (st && code && !yyjson_mut_obj_add_sint(d,result,"status",code))) { st=PANGU_NOMEM; goto done; }
    yyjson_mut_doc_set_root(d,result);
    out->data=yyjson_mut_write(d,0,&out->len);
    if (!out->data) st=PANGU_NOMEM;
  }
done:
  free(wire);
  yyjson_doc_free(response);
  yyjson_doc_free(model);
  yyjson_doc_free(context);
  yyjson_doc_free(options);
  yyjson_mut_doc_free(d);
  return st;
}
