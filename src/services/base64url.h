#ifndef PG_BASE64URL_H
#define PG_BASE64URL_H
#include "crypto-lazy.h"
#include <limits.h>

/* Caller provides 4*ceil(n/3)+1 bytes, including EVP's trailing NUL. */
static inline size_t pg_base64url(char *out,const unsigned char *data,size_t n) {
  if (!n || n>INT_MAX/2) return 0;
  int len=EVP_EncodeBlock((unsigned char *)out,data,(int)n);
  if (len<=0) return 0;
  while (len && out[len-1]=='=') --len;
  out[len]=0;
  for (int i=0;i<len;++i) {
    if (out[i]=='+') out[i]='-';
    else if (out[i]=='/') out[i]='_';
  }
  return (size_t)len;
}
#endif
