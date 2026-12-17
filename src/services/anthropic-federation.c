/* Pi anthropic-messages.ts getAnthropicFederation, Anthropic SDK 0.129.0
 * oidc-federation.ts and token-cache.ts. Each catalog owns one token. */
#include "anthropic-federation.h"
#include "login-transport.h"
#include <ctype.h>
#include <fcntl.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

static const char *names[]={"ANTHROPIC_IDENTITY_TOKEN_FILE","ANTHROPIC_FEDERATION_RULE_ID",
    "ANTHROPIC_ORGANIZATION_ID","ANTHROPIC_SERVICE_ACCOUNT_ID","ANTHROPIC_WORKSPACE_ID"};
int pg_federation_configured(void) {
  for (size_t i=0;i<3;i++) {
    const char *v=getenv(names[i]);
    if (!v || !*v) return 0;
  }
  return 1;
}
static void clear_token(buffer *b) {
  volatile char *p=b->data;
  for (size_t i=0;i<b->len;i++) p[i]=0;
  free(b->data);
  *b=(buffer){0};
}
void pg_federation_dispose(pg_federation *f) {
  clear_token(&f->token);
  free(f->source.data);
  uv_mutex_destroy(&f->mutex);
}
typedef struct { const pg_deepseek_config *cfg; pangu_core *core; } pending;
static pangu_status poll_exchange(void *ctx) {
  pending *q=ctx;
  if (pangu_core_is_cancelled(q->core)) return PANGU_CANCELLED;
  return q->cfg->poll ? q->cfg->poll(q->cfg->poll_ctx,q->core) : PANGU_OK;
}
static int secure(const char *base) {
  CURLU *u=curl_url();
  char *host=NULL;
  int ok=u && !curl_url_set(u,CURLUPART_URL,base,CURLU_DISALLOW_USER) &&
      !curl_url_get(u,CURLUPART_HOST,&host,0) && (!strncmp(base,"https://",8) ||
      (!strncmp(base,"http://",7) && (!strcmp(host,"127.0.0.1") ||
       !strcmp(host,"[::1]") || curl_strequal(host,"localhost"))));
  curl_free(host);
  curl_url_cleanup(u);
  return ok;
}
static int read_assertion(const char *path,char *text,size_t capacity) {
  uv_fs_t req;
  int fd=uv_fs_open(NULL,&req,path,O_RDONLY,0,NULL);
  uv_fs_req_cleanup(&req);
  if (fd<0) return 0;
  size_t used=0;
  int rc;
  do {
    uv_buf_t block=uv_buf_init(text+used,(unsigned)(capacity-used));
    rc=uv_fs_read(NULL,&req,fd,&block,1,-1,NULL);
    uv_fs_req_cleanup(&req);
    if (rc>0) used+=(size_t)rc;
  } while (rc>0 && used<capacity);
  uv_fs_close(NULL,&req,fd,NULL);
  uv_fs_req_cleanup(&req);
  if (rc<0 || used==capacity || memchr(text,0,used)) return 0;
  while (used && isspace((unsigned char)text[used-1])) used--;
  if (!used || used>16384) return 0;
  text[used]=0;
  return 1;
}
static pangu_status exchange(pending *q,const char *base,const char **v,buffer *token,uint64_t *expiry) {
  char assertion[16388];
  pangu_status st=PANGU_MODEL_ERROR;
  yyjson_doc *reply=NULL;
  if (read_assertion(v[0],assertion,sizeof(assertion))) {
    pg_login_field fields[7]={{"grant_type","urn:ietf:params:oauth:grant-type:jwt-bearer"},
        {"assertion",assertion},{"federation_rule_id",v[1]},{"organization_id",v[2]}};
    size_t n=4;
    if (*v[3]) fields[n++]=(pg_login_field){"service_account_id",v[3]};
    if (*v[4]) fields[n++]=(pg_login_field){"workspace_id",v[4]};
    pg_device_login_request req={.ctx=q,.poll=poll_exchange};
    st=pg_login_post(&req,base,"/v1/oauth/token",1,fields,&reply,
                     "anthropic-beta: oauth-2025-04-20,oidc-federation-2026-04-01");
    if (!st) {
      yyjson_val *root=yyjson_doc_get_root(reply),*access=yyjson_obj_get(root,"access_token");
      const char *s=yyjson_get_str(access);
      double ttl=yyjson_get_num(yyjson_obj_get(root,"expires_in"));
      if (!s || !*s || strlen(s)!=yyjson_get_len(access) || strpbrk(s,"\r\n") ||
          !isfinite(ttl) || ttl<=0 || ttl>UINT32_MAX) st=PANGU_MODEL_ERROR;
      else if (!pg_chat_append(token,s,strlen(s))) st=PANGU_NOMEM;
      else *expiry=uv_hrtime()/1000000+(uint64_t)(ttl*1000);
    }
  }
  yyjson_doc_free(reply);
  volatile char *p=assertion;
  for (size_t i=0;i<sizeof(assertion);i++) p[i]=0;
  return st;
}
pangu_status pg_federation_token(pg_federation *f,const pg_deepseek_config *cfg,
                                 pangu_core *core,pangu_slice base,buffer *out) {
  while (base.len && base.data[base.len-1]=='/') base.len--;
  buffer source={0},token={0};
  size_t offsets[5];
  const char *values[5];
  pending q={cfg,core};
  pangu_status st=PANGU_NOMEM;
  if (!pg_chat_append(&source,base.data,base.len) || !pg_chat_append(&source,"",1)) goto done;
  if (!secure(source.data)) { st=PANGU_INVALID; goto done; }
  for (size_t i=0;i<5;i++) {
    const char *v=getenv(names[i]);
    if (!v) v="";
    if (i<3 && !*v) { st=PANGU_MODEL_ERROR; goto done; }
    offsets[i]=source.len;
    if (!pg_chat_append(&source,v,strlen(v)+1)) goto done;
  }
  for (size_t i=0;i<5;i++) values[i]=source.data+offsets[i];
  uv_thread_t self=uv_thread_self();
  uint64_t expires=0;
  for (;;) {
    st=poll_exchange(&q);
    if (st) goto done;
    uv_mutex_lock(&f->mutex);
    uint64_t now=uv_hrtime()/1000000;
    int same=f->source.len==source.len && !memcmp(source.data,f->source.data,source.len);
    if (same && f->expires>now+30000 && (f->expires>now+120000 || f->retry>now || f->busy)) {
      st=pg_chat_append(out,f->token.data,f->token.len) ? PANGU_OK : PANGU_NOMEM;
      uv_mutex_unlock(&f->mutex);
      goto done;
    }
    if (!f->busy) {
      f->owner=self;
      f->busy=1;
      uv_mutex_unlock(&f->mutex);
      break;
    }
    int recursive=uv_thread_equal(&self,&f->owner);
    uv_mutex_unlock(&f->mutex);
    if (recursive) { st=PANGU_MODEL_ERROR; goto done; }
    uv_sleep(10);
  }
  st=exchange(&q,source.data,values,&token,&expires);
  uv_mutex_lock(&f->mutex);
  f->busy=0;
  if (!st) {
    clear_token(&f->token);
    free(f->source.data);
    f->source=source;
    source=(buffer){0};
    f->token=token;
    token=(buffer){0};
    f->expires=expires;
    f->retry=0;
  } else if (st==PANGU_MODEL_ERROR && f->source.len==source.len &&
             !memcmp(source.data,f->source.data,source.len) && f->expires>uv_hrtime()/1000000+30000) {
    f->retry=uv_hrtime()/1000000+5000;
    st=PANGU_OK;
  }
  if (!st && !pg_chat_append(out,f->token.data,f->token.len)) st=PANGU_NOMEM;
  uv_mutex_unlock(&f->mutex);
done:
  clear_token(&token);
  free(source.data);
  return st;
}
