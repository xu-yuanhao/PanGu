#ifndef PG_CODEX_CLAIM_H
#define PG_CODEX_CLAIM_H
#include <pangu/core/core.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>

/* Pi openai-codex.ts getAccountId. Decode only the routing claim. The
 * server authenticates the bearer; no local authorization relies on it.
 * The caller releases the returned JSON after copying the borrowed ID. */
static inline yyjson_doc *pg_codex_claim(pangu_slice token,pangu_slice *account) {
  *account=(pangu_slice){0};
  if (!token.data || !token.len || memchr(token.data,0,token.len)) return NULL;
  const char *p=memchr(token.data,'.',token.len), *end=token.data+token.len;
  if (!p) return NULL;
  ++p;
  const char *last=memchr(p,'.',(size_t)(end-p));
  if (!last || last==p || last-p>1048576 || memchr(last+1,'.',(size_t)(end-last-1))) return NULL;
  const char *alphabet="ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
  size_t len=(size_t)(last-p);
  unsigned char *bytes=malloc(len);
  if (!bytes) return NULL;
  unsigned value=0,bits=0;
  size_t n=0;
  while (p<last && *p!='=') {
    const char *digit=strchr(alphabet,*p=='+' ? '-' : *p=='/' ? '_' : *p);
    if (!digit) { free(bytes); return NULL; }
    value=(value<<6)|(unsigned)(digit-alphabet);
    bits+=6;
    if (bits>=8) {
      bits-=8;
      bytes[n++]=(unsigned char)(value>>bits);
    }
    ++p;
  }
  if (bits==6 || last-p>2 || (p!=last && ((len%4) || (size_t)(last-p)!=bits/2 || last[-1]!='='))) {
    free(bytes);
    return NULL;
  }
  yyjson_doc *doc=yyjson_read((char *)bytes,n,0);
  volatile unsigned char *wipe=bytes;
  while (n) wipe[--n]=0;
  free(bytes);
  yyjson_val *auth=yyjson_obj_get(yyjson_doc_get_root(doc),"https://api.openai.com/auth");
  yyjson_val *id=yyjson_obj_get(auth,"chatgpt_account_id");
  if (!yyjson_is_str(id) || !yyjson_get_len(id)) { yyjson_doc_free(doc); return NULL; }
  const char *text=yyjson_get_str(id);
  for (size_t i=0; i<yyjson_get_len(id); ++i)
    if ((unsigned char)text[i]<33 || (unsigned char)text[i]>126) { yyjson_doc_free(doc); return NULL; }
  *account=(pangu_slice){text,yyjson_get_len(id)};
  return doc;
}
#endif
