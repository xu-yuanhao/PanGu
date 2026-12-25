/* Pi d5b3de22 providers/radius-config.ts loadRadiusGatewayConfig. */
#include "chat-internal.h"
#include "radius-internal.h"
#include <pangu/services/resources.h>
#include "curl-lazy.h"
#include <stdlib.h>
#include <string.h>

typedef struct {
  const pg_radius_config *config;
  pg_status status;
  buffer body;
} transfer;

static int progress(void *ctx,curl_off_t a,curl_off_t b,curl_off_t c,curl_off_t d) {
  (void)a; (void)b; (void)c; (void)d;
  transfer *t=ctx;
  if (t->config->cancel && t->config->cancel(t->config->ctx)) t->status=PG_CLOSED;
  return t->status!=PG_OK;
}
static size_t receive(char *data,size_t size,size_t count,void *ctx) {
  transfer *t=ctx;
  if (!size || count>(8388608-t->body.len)/size) return 0;
  if (!pg_chat_append(&t->body,data,size*count)) { t->status=PG_NOMEM; return 0; }
  return size*count;
}
static void wipe(char *p,size_t n) {
  volatile char *bytes=p;
  while (n) bytes[--n]=0;
  free(p);
}
pg_status pg_radius_fetch(pg_scope *scope,const pg_radius_config *cfg,pangu_slice provider,
                          const char *gateway,yyjson_doc **out) {
  transfer t={.config=cfg};
  if (progress(&t,0,0,0,0)) return t.status;
  char *key=NULL;
  size_t len=0;
  pg_lease *lease=NULL;
  pg_status st=pg_service_acquire(scope,PG_NAME(PG_CREDENTIALS_SERVICE),1,&lease);
  if (!st) {
    const pg_credentials_service *credentials=pg_lease_table(lease);
    st=credentials->get_api_key(pg_lease_context(lease),provider,&key,&len);
    pg_lease_release(lease);
  }
  if (st && st!=PG_NOT_FOUND) return st;
  const char *value=key ? key : getenv("RADIUS_API_KEY");
  size_t bytes=key ? len : value ? strlen(value) : 0;
  if (!bytes) { wipe(key,len); return PG_NOT_FOUND; }
  CURL *http=curl_easy_init();
  CURLU *url=curl_url();
  struct curl_slist *headers=curl_slist_append(NULL,"Accept: application/json");
  buffer auth={0};
  st=PG_NOMEM;
  if (!http || !url || !headers) goto done;
  if (curl_url_set(url,CURLUPART_URL,gateway,CURLU_DISALLOW_USER) ||
      curl_url_set(url,CURLUPART_PATH,"/v1/config",0)) { st=PG_INVALID; goto done; }
  if (bytes) {
    if (memchr(value,0,bytes) || memchr(value,'\r',bytes) || memchr(value,'\n',bytes)) { st=PG_INVALID; goto done; }
    if (!pg_chat_append(&auth,"Authorization: Bearer ",22) || !pg_chat_append(&auth,value,bytes)) goto done;
    struct curl_slist *next=curl_slist_append(headers,auth.data);
    if (!next) goto done;
    headers=next;
  }
  st=PG_FAILED;
#define SET(k,v) do { if (curl_easy_setopt(http,k,v)!=CURLE_OK) goto done; } while (0)
  SET(CURLOPT_CURLU,url);
  SET(CURLOPT_PROTOCOLS_STR,"http,https");
  SET(CURLOPT_HTTPHEADER,headers);
  SET(CURLOPT_TIMEOUT_MS,cfg->catalog.timeout_ms ? cfg->catalog.timeout_ms : 30000L);
  SET(CURLOPT_NOSIGNAL,1L);
  SET(CURLOPT_XFERINFOFUNCTION,progress);
  SET(CURLOPT_XFERINFODATA,&t);
  SET(CURLOPT_NOPROGRESS,0L);
  SET(CURLOPT_WRITEFUNCTION,receive);
  SET(CURLOPT_WRITEDATA,&t);
#undef SET
  long code=0;
  if (!curl_easy_perform(http) && !curl_easy_getinfo(http,CURLINFO_RESPONSE_CODE,&code) &&
      code>=200 && code<300) {
    *out=yyjson_read(t.body.data,t.body.len,0);
    if (*out) st=PG_OK;
  }
done:
  curl_easy_cleanup(http);
  curl_url_cleanup(url);
  curl_slist_free_all(headers);
  wipe(key,len);
  wipe(auth.data,auth.len);
  free(t.body.data);
  return t.status ? t.status : st;
}
