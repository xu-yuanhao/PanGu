/* Pi classifier-shared.ts postClassifierRequest and provider-retry.ts.
 * A fresh timeout applies to each attempt. Do not retry a malformed 2xx. */
#include "inference-internal.h"
#include "curl-lazy.h"
#include <limits.h>
#include <stdio.h>
#include <ctype.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <uv.h>

typedef struct {
  const pg_inference_request *request;
  buffer body,headers;
  int retry;
  double ms,seconds;
  pangu_status status;
} transfer;

static pangu_status poll_request(transfer *t) {
  if (!t->status && t->request->poll) t->status=t->request->poll(t->request->ctx);
  return t->status;
}
static int progress(void *ctx,curl_off_t a,curl_off_t b,curl_off_t c,curl_off_t d) {
  (void)a; (void)b; (void)c; (void)d;
  return poll_request(ctx)!=PANGU_OK;
}
static size_t receive(char *data,size_t a,size_t b,void *ctx) {
  transfer *t=ctx;
  if (poll_request(t)) return 0;
  if (!pg_chat_append(&t->body,data,a*b)) { t->status=PANGU_NOMEM; return 0; }
  return a*b;
}
static size_t header(char *data,size_t a,size_t b,void *ctx) {
  transfer *t=ctx;
  size_t n=a*b;
  if (n>=5 && !memcmp(data,"HTTP/",5)) {
    t->headers.len=0;
    t->retry=-1;
    t->ms=t->seconds=-1;
  }
  size_t start=t->headers.len;
  if (!pg_chat_append(&t->headers,data,n)) { t->status=PANGU_NOMEM; return 0; }
  const char *p=t->headers.data+start,*v=strchr(p,':');
  if (!v) return n;
  ++v;
  while (*v==' ' || *v=='\t') ++v;
  if (curl_strnequal(p,"x-should-retry:",15)) {
    if (!strncmp(v,"true",4)) t->retry=1;
    if (!strncmp(v,"false",5)) t->retry=0;
  } else if (curl_strnequal(p,"retry-after-ms:",15) || curl_strnequal(p,"retry-after:",12)) {
    char *end=NULL;
    double delay=strtod(v,&end);
    if (end!=v && isfinite(delay)) {
      if (curl_strnequal(p,"retry-after-ms:",15)) t->ms=delay;
      else t->seconds=delay*1000;
    } else if (curl_strnequal(p,"retry-after:",12)) {
      time_t date=curl_getdate(v,NULL);
      if (date!=(time_t)-1) t->seconds=difftime(date,time(NULL))*1000;
    }
  }
  return n;
}
pangu_status pg_inference_post(const pg_inference_request *q,const char *url,pangu_slice key,
    pangu_slice body,yyjson_val *opts,const pg_provider_headers *defaults,long timeout,int opt_in,int decisions,yyjson_doc **response,long *code,long *timed_out) {
  transfer t={.request=q};
  struct curl_slist *headers=NULL;
  buffer auth={0};
  CURL *curl=curl_easy_init();
  pangu_status status=PANGU_NOMEM;
  yyjson_val *retry=yyjson_obj_get(opts,"maxRetries"),*limit=yyjson_obj_get(opts,"maxRetryDelayMs");
  uint64_t retries=retry ? yyjson_get_uint(retry) : q->kind==PG_CLASSIFIER ? 2 : 0;
  uint64_t max_delay=limit ? yyjson_get_uint(limit) : 60000;
  uint64_t ms=yyjson_get_uint(yyjson_obj_get(opts,"timeoutMs"));
  if (ms>LONG_MAX) { status=PANGU_INVALID; goto done; }
  if (!curl || !pg_chat_append(&auth,"Authorization: Bearer ",22) ||
      !pg_chat_append(&auth,key.data,key.len)) goto done;
  status=pg_request_headers(&headers,defaults,opts,opt_in,auth.data,"authorization",q->provider,url,1);
  if (status) goto done;
  long deadline=ms ? (long)ms : timeout ? timeout : 120000L;
  status=PANGU_MODEL_ERROR;
#define SET(k,v) do { if (curl_easy_setopt(curl,k,v)!=CURLE_OK) goto done; } while (0)
  SET(CURLOPT_URL,url);
  SET(CURLOPT_PROTOCOLS_STR,"https,http");
  SET(CURLOPT_NOSIGNAL,1L);
  SET(CURLOPT_HTTPHEADER,headers);
  SET(CURLOPT_POSTFIELDS,body.data);
  SET(CURLOPT_POSTFIELDSIZE_LARGE,(curl_off_t)body.len);
  SET(CURLOPT_TIMEOUT_MS,deadline);
  SET(CURLOPT_WRITEFUNCTION,receive);
  SET(CURLOPT_WRITEDATA,&t);
  SET(CURLOPT_HEADERFUNCTION,header);
  SET(CURLOPT_HEADERDATA,&t);
  SET(CURLOPT_SUPPRESS_CONNECT_HEADERS,1L);
  SET(CURLOPT_XFERINFOFUNCTION,progress);
  SET(CURLOPT_XFERINFODATA,&t);
  SET(CURLOPT_NOPROGRESS,0L);
#undef SET
  for (uint64_t i=0; !poll_request(&t); ++i) {
    t.body.len=t.headers.len=0;
    t.retry=-1;
    t.ms=t.seconds=-1;
    *code=0;
    CURLcode rc=curl_easy_perform(curl);
    *timed_out=rc==CURLE_OPERATION_TIMEDOUT ? deadline : 0;
    if (poll_request(&t) || curl_easy_getinfo(curl,CURLINFO_RESPONSE_CODE,code)) break;
    if (rc==CURLE_OK && *code>=200 && *code<300) {
      *response=yyjson_read(t.body.data,t.body.len,0);
      if (*response) status=q->response ? q->response(q->ctx,*code,(pangu_slice){t.headers.data,t.headers.len}) : PANGU_OK;
      break;
    }
    if (i>=retries || (decisions && *code==504) || t.retry==0 ||
        (t.retry<0 && !rc && *code!=408 && *code!=409 && *code!=429 && *code<500)) break;
    double delay=t.ms>=0 ? t.ms : t.seconds;
    if (delay<0) delay=(double)(500u<<(i>4 ? 4 : (unsigned)i))*(1.0-(uv_hrtime()%250)/1000.0);
    else if ((max_delay && delay>max_delay) || !isfinite(delay)) break;
    uint64_t start=uv_hrtime();
    while (!poll_request(&t)) {
      double left=delay-(uv_hrtime()-start)/1000000.0;
      if (left<=0) break;
      uv_sleep(left>20 ? 20 : (unsigned)left+1);
    }
  }
done:
  if (curl) curl_easy_cleanup(curl);
  curl_slist_free_all(headers);
  free(auth.data);
  free(t.body.data);
  free(t.headers.data);
  return t.status ? t.status : status;
}
