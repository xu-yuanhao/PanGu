/* Pi d5b3de22 utils/node-http-proxy.ts. Resolve only HTTP(S) routes,
 * before passing the chosen proxy to libcurl. No URLs in diagnostics. */
#include "chat-internal.h"
#include "curl-lazy.h"
#include <stdlib.h>
#include <string.h>

static const char *option(yyjson_val *env,const char *lower,const char *upper) {
  const char *names[]={lower,upper};
  for (size_t i=0;i<2;i++) {
    yyjson_val *v=yyjson_obj_get(env,names[i]);
    if (!v) continue;
    const char *s=yyjson_get_str(v);
    if (!s || strlen(s)!=yyjson_get_len(v)) return NULL;
    if (*s) return s;
  }
  for (size_t i=0;i<2;i++) {
    const char *s=getenv(names[i]);
    if (s && *s) return s;
  }
  return "";
}

static int excluded(const char *host,long port,const char *rules) {
  if (!strcmp(rules,"*")) return 1;
  size_t len=strlen(host);
  if (len>=2 && host[0]=='[' && host[len-1]==']') { host++; len-=2; }
  const char *sep=", \t\r\n\v\f";
  while (*rules) {
    rules+=strspn(rules,sep);
    const char *domain=rules;
    size_t n=strcspn(domain,sep);
    rules+=n;
    if (!n) break;
    const char *portstr=NULL,*end=domain+n;
    if (*domain=='[') {
      const char *right=memchr(domain,']',n);
      if (!right) continue;
      if (right+1<end && right[1]==':') portstr=right+2;
      domain++;
      n=(size_t)(right-domain);
    } else {
      const char *colon=memchr(domain,':',n);
      if (colon && !memchr(colon+1,':',(size_t)(end-colon-1))) {
        portstr=colon+1;
        n=(size_t)(colon-domain);
      }
    }
    if (portstr) {
      char *tail=NULL;
      long wanted=strtol(portstr,&tail,10);
      if (tail==portstr || tail!=end || (wanted && wanted!=port)) continue;
    }
    if (n && *domain=='*') { n--; domain++; }
    if (n && *domain=='.') { n--; domain++; }
    if (n && len>=n && (len==n || host[len-n-1]=='.') &&
        curl_strnequal(host+len-n,domain,n)) return 1;
  }
  return 0;
}

pangu_status pg_proxy_url(const char *url,yyjson_val *env,buffer *out) {
  if (env && !yyjson_is_obj(env)) return PANGU_INVALID;
  CURLU *parsed=curl_url();
  if (!parsed) return PANGU_NOMEM;
  char *host=NULL,*scheme=NULL,*port=NULL,*protocol=NULL;
  pangu_status st=PANGU_INVALID;
  if (curl_url_set(parsed,CURLUPART_URL,url,0) ||
      curl_url_get(parsed,CURLUPART_HOST,&host,0) ||
      curl_url_get(parsed,CURLUPART_PORT,&port,CURLU_DEFAULT_PORT) ||
      curl_url_get(parsed,CURLUPART_SCHEME,&scheme,0)) goto done;
  const char *rules=option(env,"no_proxy","NO_PROXY");
  if (!rules) goto done;
  if (excluded(host,strtol(port,NULL,10),rules)) { st=PANGU_OK; goto done; }
  const char *proxy=curl_strequal(scheme,"https") ? option(env,"https_proxy","HTTPS_PROXY")
                                                 : option(env,"http_proxy","HTTP_PROXY");
  if (proxy && !*proxy) proxy=option(env,"all_proxy","ALL_PROXY");
  if (!proxy || strpbrk(proxy," \r\n\t")) goto done;
  if (!*proxy) { st=PANGU_OK; goto done; }
  if ((!strstr(proxy,"://") && (!pg_chat_append(out,scheme,strlen(scheme)) ||
                                !pg_chat_append(out,"://",3))) ||
      !pg_chat_append(out,proxy,strlen(proxy))) { st=PANGU_NOMEM; goto done; }
  if (!curl_url_set(parsed,CURLUPART_URL,out->data,0) &&
      !curl_url_get(parsed,CURLUPART_SCHEME,&protocol,0) &&
      (curl_strequal(protocol,"https") || curl_strequal(protocol,"http"))) st=PANGU_OK;
done:
  curl_free(protocol);
  curl_free(host);
  curl_free(port);
  curl_free(scheme);
  curl_url_cleanup(parsed);
  return st;
}
